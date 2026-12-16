// SPDX-License-Identifier: LGPL-3.0-or-later
/*
 * vim:noexpandtab:shiftwidth=8:tabstop=8:
 *
 * Copyright (C) 2025, IBM . All rights reserved.
 * Author: Naresh Chillarege<Naresh.Chillarege@ibm.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 3 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301 USA.  see <http://www.gnu.org/licenses/
 *
 * ---------------------------------------
 */

#include <fcntl.h>
#include <poll.h>
#include <netinet/tcp.h>
#include "nfs_core.h"
#include "nfs_init.h"
#include "cqos.h"
#include "nfs_cluster_qos.h"
#include "nfs_qos.h"
#include "gsh_reflist.h"

/* How long a connection attempt may take, and the least time between two */
#define CQOS_CONNECT_TIMEOUT (1 * USEC_IN_SEC)
#define CQOS_CONNECT_RETRY (1 * USEC_IN_SEC)

/* Unanswered messages in a row after which a connection is given up */
#define CQOS_MAX_TIMEOUTS 5

/* Time over which recent usage is remembered to compare nodes */
#define CQOS_USAGE_TIME (4 * USEC_IN_SEC)

/* Bound on how long the kernel may hold unacknowledged or unsent data */
#define CQOS_SEND_TIMEOUT_SEC 1

/* If there is no I/O for UNSUB time, then unsubscribe */
#define CQOS_UNSUB_TIME (1 * USEC_IN_SEC)
#define CQOS_USEC_IN_MSEC 1000

/*
 * In the message, cqos_ops field 12 bits are used for denoting op_type
 *
 * From Lower bits, 0,1,2 bits are used for export read/write/combined bw.
 *                  3,4,5 bits are used for export read/write/combined iops.
 *                  6,7,8 bits are used for client read/write/combined bw
 *                  9,10,11 bits are used for client read/write/combined iops.
 */

#define RW_EXP_BITS 3
#define RW_CLI_BITS (RW_EXP_BITS << 6)
#define RW_IOP_EXP_BITS (RW_EXP_BITS << 3)
#define RW_IOP_CLI_BITS (RW_EXP_BITS << 9)

unsigned int cqos_initialized;
static const struct timespec msg_tout = { 0, 180000000 };

/*
 * This is global glist which holds all ceph nodes addresses
 * in the cluster
 *
 * Each node in this glist has fd, rpc client handle to send msgs
 * It also has flag to denote if this IP addr is of local system
 *
 */
struct gsh_reflist *cqos_hosts;

/**********************************************************************
 ***************** APIs FOR CLUSTER QOS RECV MSGS *********************
 *********************************************************************/

/**
 * This function compares the node to be inserted/removed in avltree,
 * and the node which is already existing in tree.
 *
 * @param [in] First of the two nodes to be compared.
 * @param [in] Second node for comparison.
 * @return -1, 0, 1, based on first node value comapared to second one.
 * returns -2 for invalid inputs.
 */
int cqos_addr_cmpf(const struct avltree_node *lhs,
		   const struct avltree_node *rhs)
{
	struct cqos_nodes_info *lk, *rk;

	lk = avltree_container_of(lhs, struct cqos_nodes_info, cqos_avl_node);
	rk = avltree_container_of(rhs, struct cqos_nodes_info, cqos_avl_node);

	return sockaddr_cmp(COMPONENT_QOS, &lk->node_addr, &rk->node_addr,
			    true);
}

/**
 * This function searches for given key in avl tree
 *
 * @param [in] root of the avl tree
 * @param [in] key to be searched in tree.
 *
 * @return corresponding node of the key in tree, NULL if it doesn't exist.
 */
static cqos_nodes_info_t *cqos_avl_node_lookup(struct avltree *cqos_subnodes,
					       const struct avltree_node *key)
{
	struct avltree_node *node =
		avltree_inline_lookup(key, cqos_subnodes, cqos_addr_cmpf);

	if (node != NULL)
		return avltree_container_of(node, cqos_nodes_info_t,
					    cqos_avl_node);
	else
		return NULL;
}

/**
 * This function inserts a new node with the given key.
 *
 * @param [in] root of the avl tree
 * @param [in] key to be inserted in tree.
 *
 * if the node already existing with given key, it doesn't do anything.
 */
static void cqos_avl_node_insert(struct avltree *cqos_subnodes,
				 struct avltree_node *key)
{
	struct avltree_node *node;

	node = avltree_inline_insert(key, cqos_subnodes, cqos_addr_cmpf);

	assert(node == NULL);
}

/**
 * This function removess the node with the given key.
 *
 * @param [in] root of the avl tree
 * @param [in] key to be removed from tree.
 */
static void cqos_avl_node_remove(struct avltree *cqos_subnodes,
				 struct avltree_node *key)
{
	avltree_remove(key, cqos_subnodes);
}

/**********************************************************************
 ***************** APIs FOR CLUSTER QOS RECV MSGS *********************
 *********************************************************************/

/**
 * This function ages recent usage and adds to it.
 *
 * @param [in] usage counter to be updated
 * @param [in] amount bytes or operations to be added, can be 0
 * @param [in] ctime current time
 * @return the resulting recent usage
 */
static uint64_t cqos_usage_add(cqos_usage_t *usage, uint64_t amount,
			       uint64_t ctime)
{
	uint64_t age = ctime > usage->updated ? ctime - usage->updated : 0;

	if (age >= CQOS_USAGE_TIME)
		usage->amount = 0;
	else
		usage->amount -=
			usage->amount / CQOS_USAGE_TIME * age +
			usage->amount % CQOS_USAGE_TIME * age / CQOS_USAGE_TIME;

	usage->amount += amount;
	usage->updated = ctime;

	return usage->amount;
}

/**
 * This function charges usage of another node to the local bucket.
 *
 * Every node charges its own usage and that of the others, so the schedules
 * (ldct) of all nodes advance at the same speed. A node whose schedule got
 * ahead of the others, for example because it heard from a node that did not
 * hear from it, would stay behind with its I/O for as long as the limit is
 * used up: nothing ever makes the schedules meet again.
 *
 * So a node with waiting I/O that gets clearly less than the other one does
 * not charge all of it, until they are about even. The node that gets the
 * most always charges everything, which is what keeps the total within the
 * limit.
 *
 * @param [in] ldct schedule of the bucket
 * @param [in] rtime time that the usage takes at the configured limit
 * @param [in] grace idle time that does not reset the schedule
 * @param [in] own recent usage of this node
 * @param [in] peer recent usage of the other node
 * @param [in] ctime current time
 */
static void cqos_charge_remote(uint64_t *ldct, uint64_t rtime, uint64_t grace,
			       uint64_t own, uint64_t peer, uint64_t ctime)
{
	if (ctime < *ldct && own < peer - peer / 4)
		rtime -= rtime / 4;

	if (ctime < *ldct + rtime + grace)
		*ldct += rtime;
	else
		*ldct = ctime + rtime;
}

/**
 * This function updates a bucket with the usage published by another node.
 *
 * @param [in] bucket Pointer to the qos_bucket_t representing the bucket
 * @param [in] bytes bandwidth usage in the message
 * @param [in] iops operations in the message
 * @param [in] peer_bytes recent bandwidth usage of the node
 * @param [in] peer_iops recent iops usage of the node
 */
static void cqos_update_bw_iops_values(qos_bucket_t *bucket, uint64_t bytes,
				       uint64_t iops, uint64_t peer_bytes,
				       uint64_t peer_iops)
{
	uint64_t ctime = get_time_in_usec();

	if (bytes != 0 && bucket->bw_subscribed)
		cqos_charge_remote(&bucket->bw_ldct,
				   bytes * USEC_IN_SEC / bucket->max_bw_allowed,
				   BW_EXPORT_FU_IO,
				   cqos_usage_add(&bucket->bw_usage, 0, ctime),
				   peer_bytes, ctime);

	if (iops != 0 && bucket->iops_subscribed)
		cqos_charge_remote(
			&bucket->iops_ldct,
			iops * (USEC_IN_SEC / bucket->max_iops_allowed),
			IOPS_DELAY_USEC,
			cqos_usage_add(&bucket->iops_usage, 0, ctime),
			peer_iops, ctime);
}

/**
 * This function adds subscribed node to the avl tree, if the node is
 * already exists in the tree, then it sets the bit for subscripred op
 * for the node. Subscribed op could be export read/write or client
 * read/write, for both bw/iops.
 *
 * @param [in] class Pointer to the qos_class_t of the export/client qos class
 * @param [in] cqos_msg message with bw/iops values from other node.
 */
static void add_subscribed_optype_to_node(qos_class_t *class_ptr,
					  cluster_qos_msg *cluster_qos_msg)
{
	cqos_nodes_info_t key;
	cqos_nodes_info_t *node_info = NULL;

	memset(&key, 0, sizeof(cqos_nodes_info_t));
	memcpy(&key.node_addr, &cluster_qos_msg->node_addr, sizeof(sockaddr_t));

	PTHREAD_MUTEX_lock(&class_ptr->lock);
	node_info = cqos_avl_node_lookup(&class_ptr->cqos_subnodes,
					 &key.cqos_avl_node);
	if (node_info == NULL) {
		/* If the node doesn't exist, add node to avl tree */
		node_info = gsh_calloc(1, sizeof(*node_info), MEM_COMP_QOS);
		memcpy(&node_info->node_addr, &cluster_qos_msg->node_addr,
		       sizeof(sockaddr_t));
		node_info->subscribed_ops = cluster_qos_msg->cqos_ops;
		cqos_avl_node_insert(&class_ptr->cqos_subnodes,
				     &node_info->cqos_avl_node);
	} else {
		/* If the node already exists, set the subscribed op to node */
		node_info->subscribed_ops |= cluster_qos_msg->cqos_ops;
	}
	PTHREAD_MUTEX_unlock(&class_ptr->lock);
}

/**
 * This function gets the buckets for read/write and calls the function
 * which sets bw/iops values published by other nodes.
 *
 * @param [in] class Pointer to the qos_class_t of the export/client qos class
 * @param [in] cqos_msg message with bw/iops values from other node.
 * @param [in] class type export/client.
 */
static void add_published_bw_iops_values(qos_class_t *class_ptr,
					 cluster_qos_msg *msg,
					 qos_class_type_t class_type)
{
	const bool is_export = class_type == QOS_EXPORT;
	const uint64_t bytes[QOS_OP_TYPES] = {
		is_export ? msg->export_rbw : msg->client_rbw,
		is_export ? msg->export_wbw : msg->client_wbw,
	};
	const uint64_t iops[QOS_OP_TYPES] = {
		is_export ? msg->export_riops : msg->client_riops,
		is_export ? msg->export_wiops : msg->client_wiops,
	};
	uint64_t peer_bytes[QOS_OP_TYPES] = { 0 };
	uint64_t peer_iops[QOS_OP_TYPES] = { 0 };
	uint64_t ctime = get_time_in_usec();
	cqos_nodes_info_t *info;
	cqos_nodes_info_t key;
	int i;

	if (!class_ptr)
		return;

	add_subscribed_optype_to_node(class_ptr, msg);

	memset(&key, 0, sizeof(key));
	key.node_addr = msg->node_addr;

	PTHREAD_MUTEX_lock(&class_ptr->lock);
	info = cqos_avl_node_lookup(&class_ptr->cqos_subnodes,
				    &key.cqos_avl_node);
	for (i = 0; info != NULL && i < QOS_OP_TYPES; i++) {
		peer_bytes[i] =
			cqos_usage_add(&info->bw_usage[i], bytes[i], ctime);
		peer_iops[i] =
			cqos_usage_add(&info->iops_usage[i], iops[i], ctime);
	}
	PTHREAD_MUTEX_unlock(&class_ptr->lock);

	for (i = 0; i < QOS_OP_TYPES; i++) {
		qos_bucket_t *bucket;

		if (class_ptr->bw_enabled)
			bucket = qos_get_bw_bucket(class_ptr, i);
		else
			bucket = qos_get_iops_bucket(class_ptr, i);

		if (bucket == NULL)
			continue;

		PTHREAD_MUTEX_lock(&bucket->lock);
		cqos_update_bw_iops_values(bucket, bytes[i], iops[i],
					   peer_bytes[i], peer_iops[i]);
		PTHREAD_MUTEX_unlock(&bucket->lock);
	}
}

/**
 * This function gets called when published message received from
 * other nodes. It checks if qos_class exists for this export
 *
 * @param [in] gsh_export pointer for which published message received.
 * @param [in] cqos_msg message with bw/iops values from other node.
 */
static void cqos_recv_publish_pe(struct gsh_export *export,
				 cluster_qos_msg *cluster_qos_msg)
{
	if (!export->qos_class) {
		return;
	}
	add_published_bw_iops_values(export->qos_class, cluster_qos_msg,
				     QOS_EXPORT);
}

/**
 * This function gets called when published message received from
 * other nodes. It checks if qos_class exists for this client
 *
 * @param [in] gsh_client pointer for which published message received.
 * @param [in] cqos_msg message with bw/iops values from other node.
 */
static void cqos_recv_publish_pc(struct gsh_client *client,
				 cluster_qos_msg *cluster_qos_msg)
{
	if (!client->qos_class) {
		return;
	}
	add_published_bw_iops_values(client->qos_class, cluster_qos_msg,
				     QOS_CLIENT);
}

/**
 * This function gets called when subscribed  message received from
 * other nodes. It checks if qos_class exists for this export
 *
 * @param [in] gsh_export pointer for which subscribe message received.
 * @param [in] cqos_msg message with subscribe op info from other node.
 */
static void cqos_recv_subscribe_pe(struct gsh_export *export,
				   cluster_qos_msg *cluster_qos_msg)
{
	if (!export->qos_class) {
		return;
	}
	add_subscribed_optype_to_node(export->qos_class, cluster_qos_msg);
}

/**
 * This function gets called when subscribed  message received from
 * other nodes. It checks if qos_class exists for this client
 *
 * @param [in] gsh_client pointer for which subscribe message received.
 * @param [in] cqos_msg message with subscribe op info from other node.
 */
static void cqos_recv_subscribe_pc(struct gsh_client *client,
				   cluster_qos_msg *cluster_qos_msg)
{
	if (!client->qos_class) {
		return;
	}
	add_subscribed_optype_to_node(client->qos_class, cluster_qos_msg);
}

/**
 * This function gets called when unsubscribe  message received from
 * other nodes.
 *
 * @param [in] class pointer for which subscribe message received.
 * @param [in] cqos_msg message with unsubscribe op info from other node.
 */
static void unsubscribe_optype_from_node(qos_class_t *class_ptr,
					 cluster_qos_msg *cluster_qos_msg)
{
	cqos_nodes_info_t key;
	cqos_nodes_info_t *node_info = NULL;

	memset(&key, 0, sizeof(cqos_nodes_info_t));
	memcpy(&key.node_addr, &cluster_qos_msg->node_addr, sizeof(sockaddr_t));

	PTHREAD_MUTEX_lock(&class_ptr->lock);
	node_info = cqos_avl_node_lookup(&class_ptr->cqos_subnodes,
					 &key.cqos_avl_node);
	if (node_info == NULL) {
		PTHREAD_MUTEX_unlock(&class_ptr->lock);
		return;
	} else {
		node_info->subscribed_ops &= ~cluster_qos_msg->cqos_ops;
	}

	/* if node is not subscribed to any channel, delete it */

	if (node_info->subscribed_ops == 0) {
		cqos_avl_node_remove(&class_ptr->cqos_subnodes,
				     &node_info->cqos_avl_node);
		gsh_free(node_info, MEM_COMP_QOS);
	}
	PTHREAD_MUTEX_unlock(&class_ptr->lock);
}

/**
 * This function frees all subscribed nodes of a class that is going away.
 *
 * @param [in] class Pointer to the qos_class_t of the export/client qos class
 */
void cqos_free_subnodes(qos_class_t *class_ptr)
{
	struct avltree_node *node;

	PTHREAD_MUTEX_lock(&class_ptr->lock);
	while ((node = avltree_first(&class_ptr->cqos_subnodes)) != NULL) {
		cqos_avl_node_remove(&class_ptr->cqos_subnodes, node);
		gsh_free(avltree_container_of(node, cqos_nodes_info_t,
					      cqos_avl_node),
			 MEM_COMP_QOS);
	}
	PTHREAD_MUTEX_unlock(&class_ptr->lock);
}

/**
 * This function gets called when subscribed  message received from
 * other nodes. It checks if qos_class exists for this client
 *
 * @param [in] gsh_client pointer for which unsubscribe message received.
 * @param [in] cqos_msg message with unsubscribed op info from other node.
 */
static void cqos_recv_unsubscribe_pc(struct gsh_client *client,
				     cluster_qos_msg *cluster_qos_msg)
{
	if (!client->qos_class) {
		return;
	}
	unsubscribe_optype_from_node(client->qos_class, cluster_qos_msg);
}

/**
 * This function gets called when unsubscribed  message received from
 * other nodes. It checks if qos_class exists for this export
 *
 * @param [in] gsh_export pointer for which unsubscribe message received.
 * @param [in] cqos_msg message with unsubscribed op info from other node.
 */
static void cqos_recv_unsubscribe_pe(struct gsh_export *export,
				     cluster_qos_msg *cluster_qos_msg)
{
	if (!export->qos_class) {
		return;
	}
	unsubscribe_optype_from_node(export->qos_class, cluster_qos_msg);
}

/**
 * This function process cluster qos message when perexport or
 * pepc mode is enabled. It checks what is command type i.e
 * publish/subscribe/unsubscribe
 *
 * @param [in] cqos_msg message from other nodes in cluster
 */
static void cluster_qos_process_pe(cluster_qos_msg *cluster_qos_msg)
{
	struct gsh_export *export;

	export = get_gsh_export(cluster_qos_msg->export_id);
	if (export == NULL) {
		LogDebug(COMPONENT_QOS, "export details not found for id:%d",
			 cluster_qos_msg->export_id);
		return;
	}

	if (cluster_qos_msg->cqos_cmd == CQOS_PUBLISH) {
		cqos_recv_publish_pe(export, cluster_qos_msg);
	} else if (cluster_qos_msg->cqos_cmd == CQOS_SUBSCRIBE) {
		cqos_recv_subscribe_pe(export, cluster_qos_msg);
	} else if (cluster_qos_msg->cqos_cmd == CQOS_UNSUBSCRIBE) {
		cqos_recv_unsubscribe_pe(export, cluster_qos_msg);
	}

	put_gsh_export(export);
}

/**
 * This function process cluster qos message when perclient
 * mode is enabled. It checks what is command type i.e
 * publish/subscribe/unsubscribe
 *
 * @param [in] cqos_msg message from other nodes in cluster
 */
static void cluster_qos_process_pc(cluster_qos_msg *cluster_qos_msg)
{
	struct gsh_client *client;

	client = get_gsh_client(&cluster_qos_msg->client_addr, true);

	if (client == NULL) {
		LogDebug(COMPONENT_QOS, "Given client details not found");
		return;
	}

	if (cluster_qos_msg->cqos_cmd == CQOS_PUBLISH) {
		cqos_recv_publish_pc(client, cluster_qos_msg);
	} else if (cluster_qos_msg->cqos_cmd == CQOS_SUBSCRIBE) {
		cqos_recv_subscribe_pc(client, cluster_qos_msg);
	} else if (cluster_qos_msg->cqos_cmd == CQOS_UNSUBSCRIBE) {
		cqos_recv_unsubscribe_pc(client, cluster_qos_msg);
	}

	put_gsh_client(client);
}

/**
 * This function is entry point for processing the received cqos
 * message. It check what is the qos mode enabled, and processes
 * accordingly
 *
 * @param [in] cqos_msg message from other nodes in cluster
 */
void cluster_qos_process(cluster_qos_msg *cluster_qos_msg)
{
	if (g_qos_config->qos_type == QOS_NOT_ENABLED ||
	    g_qos_config->enable_qos == 0) {
		return;
	} else if (g_qos_config->qos_type == QOS_PER_EXPORT_ENABLED) {
		cluster_qos_process_pe(cluster_qos_msg);
	} else if (g_qos_config->qos_type == QOS_PER_CLIENT_ENABLED) {
		cluster_qos_process_pc(cluster_qos_msg);
	} else if (g_qos_config->qos_type == QOS_PEREXPORT_PERCLIENT_ENABLED) {
		/*
		 * In case of PePc type, to avoid cluster qos traffic
		 * we support only Per_Export mode in cqos even if standalone
		 * QoS is configured with PePc.
		 */
		LogDebug(COMPONENT_QOS,
			 "Cqos doesn't support PePc mode, enabled PerExport");
		cluster_qos_process_pe(cluster_qos_msg);
	} else {
		LogDebug(COMPONENT_QOS, " INVALID QOS_TYPE:%d",
			 g_qos_config->qos_type);
	}
}

/**********************************************************************
 ***************** APIs FOR CLUSTER QOS SEND MSGS *********************
 *********************************************************************/

/**
 * This function takes a reference to the current list of cluster nodes.
 *
 * The RCU read lock keeps populate_cqos_hosts() from dropping the list
 * between reading the pointer and taking the reference.
 *
 * @return the list, to be released with gsh_reflist_put(), or NULL.
 */
static struct gsh_reflist *cqos_hosts_get(void)
{
	struct gsh_reflist *hosts;

	rcu_read_lock();
	hosts = rcu_dereference(cqos_hosts);
	if (hosts != NULL)
		hosts = gsh_reflist_get(hosts);
	rcu_read_unlock();

	return hosts;
}

/**
 * This function drops the connection to a node, whatever state it is in.
 *
 * Once there is an rpc client handle the transport owns the socket and
 * closes it when the last user is gone. Closing it here would leave the
 * transport behind, to be found again by the next socket that happens to
 * get the same descriptor.
 *
 * @note node->cqos_lock must be held, or the node be unreachable for others.
 */
static void cqos_node_drop(cqos_ceph_nodes_t *node)
{
	if (node->cqos_clnt != NULL) {
		CLNT_DESTROY(node->cqos_clnt);
		node->cqos_clnt = NULL;
	}

	if (node->cqos_fd >= 0) {
		close(node->cqos_fd);
		node->cqos_fd = -1;
	}

	node->cqos_timeouts = 0;
}

/**
 * This function records that a node can not be reached. Only the first failure
 * in a row is logged as a warning.
 *
 * The next attempt is due a fixed time after the last one was started. So a
 * connection that was up for a while is replaced without delay, usage is not
 * exchanged in the meantime.
 */
static void cqos_node_failed(cqos_ceph_nodes_t *node, const char *what, int err)
{
	char ip[SOCK_NAME_MAX];
	struct display_buffer dspbuf = { sizeof(ip), ip, ip };

	cqos_node_drop(node);

	display_sockip(&dspbuf, &node->cqos_node_addr);

	if (!node->cqos_unreachable)
		LogWarn(COMPONENT_QOS, "CQOS: node %s: %s: %s", ip, what,
			strerror(err));
	else
		LogDebug(COMPONENT_QOS, "CQOS: node %s: %s: %s", ip, what,
			 strerror(err));

	node->cqos_unreachable = true;
}

/**
 * This function releases a node of the list, called with the last reference.
 */
void cqos_hosts_release(struct glist_head *list, mem_components_t comp)
{
	cqos_ceph_nodes_t *node =
		container_of(list, cqos_ceph_nodes_t, cqos_node_list);

	cqos_node_drop(node);
	PTHREAD_MUTEX_destroy(&node->cqos_lock);
	gsh_free(node, comp);
}

/**
 * This function creates the rpc client handle for a connected socket.
 *
 * @return true if messages can be sent to the node.
 */
static bool cqos_create_rpc_client(cqos_ceph_nodes_t *node)
{
	struct timeval tv = { .tv_sec = CQOS_SEND_TIMEOUT_SEC };
	int flags = fcntl(node->cqos_fd, F_GETFL);
	SVCXPRT *xprt;
	CLIENT *clnt;

	/* The transport does its own polling and expects a blocking socket */
	if (flags < 0 ||
	    fcntl(node->cqos_fd, F_SETFL, flags & ~O_NONBLOCK) < 0 ||
	    setsockopt(node->cqos_fd, SOL_SOCKET, SO_SNDTIMEO, &tv,
		       sizeof(tv)) < 0)
		return false;

	clnt = clnt_vc_ncreatef(node->cqos_fd, &node->cqos_node_addr, CQOSPROG,
				CQOS_VERS, 0, 0, CLNT_CREATE_FLAG_CLOSE);
	if (CLNT_FAILURE(clnt)) {
		char *err = rpc_sperror(&clnt->cl_error, "failed");

		LogCrit(COMPONENT_QOS, "CQOS: creating rpc client %s", err);
		free_sperror(err);
		CLNT_DESTROY(clnt);
		errno = EIO;
		return false;
	}

	/* Nobody shares this transport: destroy it, and with it the socket,
	 * together with the client handle.
	 */
	clnt->cl_flags |= CLNT_FLAG_LOCAL;
	node->cqos_fd = -1;
	node->cqos_clnt = clnt;

	/* Replies and timeouts are delivered by the event channel */
	xprt = clnt_vc_get_client_xprt(clnt);
	if (xprt == NULL ||
	    svc_rqst_evchan_reg(0, xprt, SVC_RQST_FLAG_NONE) != 0) {
		errno = EIO;
		return false;
	}

	return true;
}

/**
 * This function starts connecting to a node, without waiting for the result.
 */
static void cqos_start_connect(cqos_ceph_nodes_t *node)
{
	sockaddr_t *addr = &node->cqos_node_addr;
	unsigned int user_timeout = CQOS_SEND_TIMEOUT_SEC * 1000;
	in_port_t port = htons(nfs_param.core_param.port[P_CQOS]);
	uint64_t ctime = get_time_in_usec();
	socklen_t len;
	int one = 1;

	node->cqos_next_connect = ctime + CQOS_CONNECT_RETRY;
	node->cqos_connect_deadline = ctime + CQOS_CONNECT_TIMEOUT;

	if (addr->ss_family == AF_INET6) {
		((struct sockaddr_in6 *)addr)->sin6_port = port;
		len = sizeof(struct sockaddr_in6);
	} else {
		((struct sockaddr_in *)addr)->sin_port = port;
		len = sizeof(struct sockaddr_in);
	}

	node->cqos_fd = socket(addr->ss_family,
			       SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
			       IPPROTO_TCP);
	if (node->cqos_fd < 0) {
		cqos_node_failed(node, "socket", errno);
		return;
	}

	/* Best effort, the message timeout catches a dead node as well */
	(void)setsockopt(node->cqos_fd, IPPROTO_TCP, TCP_NODELAY, &one,
			 sizeof(one));
	(void)setsockopt(node->cqos_fd, IPPROTO_TCP, TCP_USER_TIMEOUT,
			 &user_timeout, sizeof(user_timeout));

	if (connect(node->cqos_fd, (struct sockaddr *)addr, len) < 0 &&
	    errno != EINPROGRESS)
		cqos_node_failed(node, "connect", errno);
}

/**
 * This function checks on a connection attempt, without waiting.
 *
 * @return true if the node has just become connected.
 */
static bool cqos_check_connect(cqos_ceph_nodes_t *node)
{
	struct pollfd pfd = { .fd = node->cqos_fd, .events = POLLOUT };
	socklen_t len = sizeof(int);
	int err = 0;

	if (poll(&pfd, 1, 0) <= 0) {
		if (get_time_in_usec() >= node->cqos_connect_deadline)
			cqos_node_failed(node, "connect", ETIMEDOUT);
		return false;
	}

	if (getsockopt(node->cqos_fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
		err = errno;

	if (err != 0) {
		cqos_node_failed(node, "connect", err);
		return false;
	}

	if (!cqos_create_rpc_client(node)) {
		cqos_node_failed(node, "rpc client", errno);
		return false;
	}

	if (node->cqos_unreachable) {
		char ip[SOCK_NAME_MAX];
		struct display_buffer dspbuf = { sizeof(ip), ip, ip };

		display_sockip(&dspbuf, &node->cqos_node_addr);
		LogEvent(COMPONENT_QOS, "CQOS: node %s is connected again", ip);
	}

	node->cqos_unreachable = false;
	return true;
}

/**
 * This function brings the connections to all nodes forward. It runs only in
 * the pubsub thread and holds no lock that I/O depends on. It never waits: a
 * node that does not answer must not delay anything for the other ones.
 *
 * @return true if a node has just become connected. It may have missed our
 *         subscriptions, so they have to be sent again.
 */
static bool cqos_maintain_connections(void)
{
	struct gsh_reflist *hosts = cqos_hosts_get();
	struct glist_head *glist;
	bool connected = false;

	if (hosts == NULL)
		return false;

	glist_for_each(glist, &hosts->grl_list) {
		cqos_ceph_nodes_t *node =
			glist_entry(glist, cqos_ceph_nodes_t, cqos_node_list);

		PTHREAD_MUTEX_lock(&node->cqos_lock);

		if (node->cqos_clnt != NULL) {
			SVCXPRT *xprt =
				clnt_vc_get_client_xprt(node->cqos_clnt);

			/* Closed by the other end */
			if (xprt->xp_flags & SVC_XPRT_FLAG_DESTROYED)
				cqos_node_failed(node, "connection",
						 ECONNRESET);
		} else {
			if (node->cqos_fd < 0 &&
			    get_time_in_usec() >= node->cqos_next_connect)
				cqos_start_connect(node);

			if (node->cqos_fd >= 0)
				connected |= cqos_check_connect(node);
		}

		PTHREAD_MUTEX_unlock(&node->cqos_lock);
	}

	gsh_reflist_put(hosts);

	return connected;
}

/* A message on its way, which has to live as long as the request */
struct cqos_request {
	struct clnt_req cc;
	cluster_qos_msg msg;
};

/* Free RPC callback request context */
static void cqos_rpc_call_free(struct clnt_req *cc, size_t unused,
			       const char *file, int line, const char *function)
{
	gsh_free(container_of(cc, struct cqos_request, cc), MEM_COMP_QOS);
}

/**
 * This function is a callback function, called once when the message has been
 * answered, or when there was no answer in time.
 *
 * A lost message is not sent again: it has the usage of one short interval,
 * which is out of date by now.
 */
static void cqos_rpc_call_process(struct clnt_req *cc)
{
	enum clnt_stat stat = cc->cc_error.re_status;
	struct gsh_reflist *hosts = cqos_hosts_get();
	struct glist_head *glist;

	if (hosts == NULL)
		goto out;

	glist_for_each(glist, &hosts->grl_list) {
		cqos_ceph_nodes_t *node =
			glist_entry(glist, cqos_ceph_nodes_t, cqos_node_list);
		bool found;

		PTHREAD_MUTEX_lock(&node->cqos_lock);

		found = node->cqos_clnt == cc->cc_clnt;
		if (found) {
			if (stat == RPC_SUCCESS)
				node->cqos_timeouts = 0;
			else if (stat != RPC_TIMEDOUT)
				cqos_node_failed(node, clnt_sperrno(stat), EIO);
			else if (++node->cqos_timeouts >= CQOS_MAX_TIMEOUTS)
				cqos_node_failed(node, "no answer", ETIMEDOUT);
		}

		PTHREAD_MUTEX_unlock(&node->cqos_lock);

		if (found)
			break;
	}

	gsh_reflist_put(hosts);
out:
	clnt_req_release(cc);
}

/**
 * This function queues a message for a node. It neither waits for the message
 * to be sent nor for the answer, so it can be called from the I/O path.
 *
 * If the node is not connected the message is dropped. The pubsub thread
 * takes care of the connection, see cqos_maintain_connections().
 *
 * @param [in] cqos_ceph_nodes_t to which msg needs to be sent
 * @param [in] cqos message that needs to be sent
 */
static void cqos_process_send_msg(cqos_ceph_nodes_t *node,
				  const cluster_qos_msg *msg)
{
	struct cqos_request *req;
	enum clnt_stat stat;
	CLIENT *clnt;

	PTHREAD_MUTEX_lock(&node->cqos_lock);
	clnt = node->cqos_clnt;
	if (clnt != NULL)
		CLNT_REF(clnt, CLNT_REF_FLAG_NONE);
	PTHREAD_MUTEX_unlock(&node->cqos_lock);

	if (clnt == NULL)
		return;

	req = gsh_calloc(1, sizeof(*req), MEM_COMP_QOS);
	req->msg = *msg;

	clnt_req_fill(&req->cc, clnt, authnone_ncreate(), CQOSPROC_PUBSUB_MSG,
		      (xdrproc_t)xdr_cluster_qos_msg, &req->msg,
		      (xdrproc_t)xdr_void, NULL);
	req->cc.cc_free_cb = cqos_rpc_call_free;

	stat = clnt_req_setup(&req->cc, msg_tout);
	if (stat != RPC_SUCCESS) {
		/* Nothing was set up, so there is nothing to release */
		clnt_req_fini(&req->cc);
		gsh_free(req, MEM_COMP_QOS);
	} else {
		req->cc.cc_process_cb = cqos_rpc_call_process;

		/* From here on the callback owns the request, unless the call
		 * could not be made.
		 */
		stat = CLNT_CALL_BACK(&req->cc);
		if (stat != RPC_SUCCESS)
			clnt_req_release(&req->cc);
	}

	if (stat != RPC_SUCCESS) {
		PTHREAD_MUTEX_lock(&node->cqos_lock);
		if (node->cqos_clnt == clnt)
			cqos_node_failed(node, clnt_sperrno(stat), EIO);
		PTHREAD_MUTEX_unlock(&node->cqos_lock);
	}

	CLNT_RELEASE(clnt, CLNT_RELEASE_FLAG_NONE);
}

/**
 * This function tries to send sub/unsub message to all nodes.
 * This is to notify all ceph nodes that currently I/O is going on
 * for this export/client.
 *
 * Unsub message is to notify that I/O has been completed.
 *
 * Subscribe/Unsubscribe messages are for all ceph nodes.
 *
 * Publish messages are only for subscribed nodes to this export/client.
 *
 * we need not send any message to local system.
 *
 * @param [in] cluster qos message that needs to be sent.
 */
static void send_sub_unsub_msg_to_nodes(const cluster_qos_msg *msg)
{
	struct gsh_reflist *hosts = cqos_hosts_get();
	struct glist_head *glist;

	if (hosts == NULL)
		return;

	glist_for_each(glist, &hosts->grl_list)
		cqos_process_send_msg(glist_entry(glist, cqos_ceph_nodes_t,
						  cqos_node_list),
				      msg);

	gsh_reflist_put(hosts);
}

/**
 * This function will be called from QoS module, it checks for bandwidth
 * subscription for export/client.
 *
 * If this node already subscribed for this op_type then it returns.
 *
 * If not subscribed, it will subscribe and send msg to all nodes.
 *
 * @param [in] qos class Pointer of the export/client.
 * @param [in] op_type is READ/WRITE
 * @param [in] class_type is EXPORT/CLIENT
 */
void check_cqos_bw_subscription(qos_class_t *qos_class, qos_op_type_t op_type,
				qos_class_type_t class_type)
{
	qos_bucket_t *bucket;
	uint32_t subscribe_op = 0;
	cluster_qos_msg subscribe_qos_msg;
	uint64_t ctime = get_time_in_usec();

	memset(&subscribe_qos_msg, 0, sizeof(cluster_qos_msg));

	bucket = qos_get_bw_bucket(qos_class, op_type);

	if (bucket == NULL) {
		return;
	}

	if (bucket->bw_subscribed == true) {
		return;
	}

	bucket->bw_subscribed = true;
	bucket->bw_last_published_time = ctime;
	if (class_type == QOS_EXPORT) {
		subscribe_qos_msg.export_id = qos_class->gsh_export->export_id;
		subscribe_op = (op_type == QOS_READ) ? CQOS_EXPORT_RBW
						     : CQOS_EXPORT_WBW;
		if (qos_class->combined_rw_bw_control == true)
			subscribe_op = CQOS_EXPORT_CBW;
		subscribe_qos_msg.cqos_ops |= 1 << (subscribe_op - 1);
	} else if (class_type == QOS_CLIENT) {
		memcpy(&subscribe_qos_msg.client_addr,
		       &qos_class->gsh_client->cl_addrbuf, sizeof(sockaddr_t));
		subscribe_op = (op_type == QOS_READ) ? CQOS_CLIENT_RBW
						     : CQOS_CLIENT_WBW;
		if (qos_class->combined_rw_bw_control == true)
			subscribe_op = CQOS_CLIENT_CBW;
		subscribe_qos_msg.cqos_ops |= 1 << (subscribe_op - 1);
	}

	subscribe_qos_msg.cqos_cmd = CQOS_SUBSCRIBE;
	send_sub_unsub_msg_to_nodes(&subscribe_qos_msg);
}

/**
 * This function will be called from QoS module, it checks for iops
 * subscription for export/client.
 *
 * If this node already subscribed for this op_type then it returns.
 *
 * If not subscribed, it will subscribe and send msg to all nodes.
 *
 * @param [in] qos class Pointer of the export/client.
 * @param [in] op_type is READ/WRITE
 * @param [in] class_type is EXPORT/CLIENT
 */
void check_cqos_iops_subscription(qos_class_t *qos_class, qos_op_type_t op_type,
				  qos_class_type_t class_type)
{
	qos_bucket_t *bucket;
	uint32_t subscribe_op = 0;
	cluster_qos_msg subscribe_qos_msg;
	uint64_t ctime = get_time_in_usec();

	memset(&subscribe_qos_msg, 0, sizeof(cluster_qos_msg));

	bucket = qos_get_iops_bucket(qos_class, op_type);

	if (bucket == NULL) {
		return;
	}

	if (bucket->iops_subscribed == true) {
		return;
	}

	bucket->iops_subscribed = true;
	bucket->iops_last_published_time = ctime;
	if (class_type == QOS_EXPORT) {
		subscribe_qos_msg.export_id = qos_class->gsh_export->export_id;
		subscribe_op = (op_type == QOS_READ) ? CQOS_EXPORT_RIOPS
						     : CQOS_EXPORT_WIOPS;

		if (qos_class->combined_rw_iops_control == true)
			subscribe_op = CQOS_EXPORT_CIOPS;
		subscribe_qos_msg.cqos_ops |= 1 << (subscribe_op - 1);
	} else if (class_type == QOS_CLIENT) {
		memcpy(&subscribe_qos_msg.client_addr,
		       &qos_class->gsh_client->cl_addrbuf, sizeof(sockaddr_t));
		subscribe_op = (op_type == QOS_READ) ? CQOS_CLIENT_RIOPS
						     : CQOS_CLIENT_WIOPS;
		if (qos_class->combined_rw_iops_control == true)
			subscribe_op = CQOS_CLIENT_CIOPS;
		subscribe_qos_msg.cqos_ops |= 1 << (subscribe_op - 1);
	}
	subscribe_qos_msg.cqos_cmd = CQOS_SUBSCRIBE;
	send_sub_unsub_msg_to_nodes(&subscribe_qos_msg);
}

/**
 * This function populates all write op_type info, for bw/iops
 * If this node is already subscribed i.e if write I/O is going on,
 * then it will populate processed bw/iops count for export/client.
 *
 * If there is no write bytes processed for this class in the given time
 * interval, then it will populate unsubscribed message as well for sending.
 *
 *
 * In the message, cqos_ops field 12 bits are used for denoting op_type
 *
 * From Lower bits, 0,1,2 bits are used for export read/write/combined bw.
 *                  3,4,5 bits are used for export read/write/combined iops.
 *                  6,7,8 bits are used for client read/write/combined bw
 *                  9,10,11 bits are used for client read/write/combined iops.
 *
 * @param [in] bucket Pointer to the qos_bucket_t representing the bucket
 * @param [in] qos class Pointer of the export/client.
 * @param [in] class_type is EXPORT/CLIENT
 * @param [in] publish cqos message that needs to be sent
 * @param [in] unsubscribe cqos message that needs to be sent
 */
static void populate_pubsub_write_info(qos_bucket_t *bucket,
				       qos_class_t *class_ptr,
				       qos_class_type_t class_type,
				       cluster_qos_msg *publish_qos_msg,
				       cluster_qos_msg *unsubscribe_qos_msg)
{
	cqos_ops_type_t cqos_op_type;
	uint16_t export_id = class_ptr->gsh_export->export_id;
	sockaddr_t *cli_addr = &class_ptr->gsh_client->cl_addrbuf;
	bool bw_subscribed = bucket->bw_subscribed;
	uint64_t bw_consumed = bucket->bw_consumed_intime;
	bool iops_subscribed = bucket->iops_subscribed;
	uint64_t iops_consumed = bucket->iops_consumed_intime;
	uint64_t ctime = get_time_in_usec();
	cluster_qos_msg *pMsg = publish_qos_msg;
	cluster_qos_msg *uMsg = unsubscribe_qos_msg;

	pMsg->cqos_cmd = CQOS_PUBLISH;
	uMsg->cqos_cmd = CQOS_UNSUBSCRIBE;

	if (class_type == QOS_EXPORT) {
		pMsg->export_id = export_id;
		uMsg->export_id = export_id;
	} else if (class_type == QOS_CLIENT) {
		memcpy(&pMsg->client_addr, cli_addr, sizeof(sockaddr_t));
		memcpy(&uMsg->client_addr, cli_addr, sizeof(sockaddr_t));
	}

	if (bw_subscribed == true && bw_consumed != 0) {
		cqos_op_type = (class_type == QOS_EXPORT) ? CQOS_EXPORT_WBW
							  : CQOS_CLIENT_WBW;
		pMsg->cqos_ops |= 1 << (cqos_op_type - 1);
		if (class_type == QOS_EXPORT) {
			pMsg->export_wbw = bw_consumed;
		} else if (class_type == QOS_CLIENT) {
			pMsg->client_wbw = bw_consumed;
		}
		cqos_usage_add(&bucket->bw_usage, bw_consumed, ctime);
		bucket->bw_last_published_time = ctime;
		bucket->bw_consumed_intime = 0;
	} else if (bw_subscribed == true && bw_consumed == 0) {
		if (ctime - bucket->bw_last_published_time > CQOS_UNSUB_TIME) {
			cqos_op_type = (class_type == QOS_EXPORT)
					       ? CQOS_EXPORT_WBW
					       : CQOS_CLIENT_WBW;
			uMsg->cqos_ops |= 1 << (cqos_op_type - 1);
			bucket->bw_subscribed = false;
		}
	}

	if (iops_subscribed == true && iops_consumed != 0) {
		cqos_op_type = (class_type == QOS_EXPORT) ? CQOS_EXPORT_WIOPS
							  : CQOS_CLIENT_WIOPS;
		pMsg->cqos_ops |= 1 << (cqos_op_type - 1);
		if (class_type == QOS_EXPORT) {
			pMsg->export_wiops = iops_consumed;
		} else if (class_type == QOS_CLIENT) {
			pMsg->client_wiops = iops_consumed;
		}
		cqos_usage_add(&bucket->iops_usage, iops_consumed, ctime);
		bucket->iops_last_published_time = ctime;
		bucket->iops_consumed_intime = 0;
	} else if (iops_subscribed == true && iops_consumed == 0) {
		if (ctime - bucket->iops_last_published_time >
		    CQOS_UNSUB_TIME) {
			cqos_op_type = (class_type == QOS_EXPORT)
					       ? CQOS_EXPORT_WIOPS
					       : CQOS_CLIENT_WIOPS;
			uMsg->cqos_ops |= 1 << (cqos_op_type - 1);
			bucket->iops_subscribed = false;
		}
	}
}

/**
 * This function papulates all read op_type info, for bw/iops
 * If this node is already subscribed i.e if read I/O is going on,
 * then it will populate processed bw/iops count for export/client.
 *
 * If there is no read bytes processed for this class in the given time
 * interval, then it will populate unsubscribed message as well for sending.
 *
 *
 * In the message, cqos_ops field 12 bits are used for denoting op_type
 *
 * From Lower bits, 0,1,2 bits are used for export read/write/combined bw.
 *                  3,4,5 bits are used for export read/write/combined iops.
 *                  6,7,8 bits are used for client read/write/combined bw
 *                  9,10,11 bits are used for client read/write/combined iops.
 *
 *
 * @param [in] bucket Pointer to the qos_bucket_t representing the bucket
 * @param [in] qos class Pointer of the export/client.
 * @param [in] class_type is EXPORT/CLIENT
 * @param [in] publish cqos message that needs to be sent
 * @param [in] unsubscribe cqos message that needs to be sent
 */
static void populate_pubsub_read_info(qos_bucket_t *bucket,
				      qos_class_t *class_ptr,
				      qos_class_type_t class_type,
				      cluster_qos_msg *publish_qos_msg,
				      cluster_qos_msg *unsubscribe_qos_msg)
{
	cqos_ops_type_t cqos_op_type;
	uint16_t export_id = class_ptr->gsh_export->export_id;
	sockaddr_t *cli_addr = &class_ptr->gsh_client->cl_addrbuf;
	bool bw_subscribed = bucket->bw_subscribed;
	uint64_t bw_consumed = bucket->bw_consumed_intime;
	bool iops_subscribed = bucket->iops_subscribed;
	uint64_t iops_consumed = bucket->iops_consumed_intime;
	uint64_t ctime = get_time_in_usec();
	cluster_qos_msg *pMsg = publish_qos_msg;
	cluster_qos_msg *uMsg = unsubscribe_qos_msg;

	pMsg->cqos_cmd = CQOS_PUBLISH;
	uMsg->cqos_cmd = CQOS_UNSUBSCRIBE;

	if (class_type == QOS_EXPORT) {
		pMsg->export_id = export_id;
		uMsg->export_id = export_id;
	} else if (class_type == QOS_CLIENT) {
		memcpy(&pMsg->client_addr, cli_addr, sizeof(sockaddr_t));
		memcpy(&uMsg->client_addr, cli_addr, sizeof(sockaddr_t));
	}

	if (bw_subscribed == true && bw_consumed != 0) {
		cqos_op_type = (class_type == QOS_EXPORT) ? CQOS_EXPORT_RBW
							  : CQOS_CLIENT_RBW;
		pMsg->cqos_ops |= 1 << (cqos_op_type - 1);
		if (class_type == QOS_EXPORT) {
			pMsg->export_rbw = bw_consumed;
		} else if (class_type == QOS_CLIENT) {
			pMsg->client_rbw = bw_consumed;
		}
		cqos_usage_add(&bucket->bw_usage, bw_consumed, ctime);
		bucket->bw_last_published_time = ctime;
		bucket->bw_consumed_intime = 0;
	} else if (bw_subscribed == 1 && bw_consumed == 0) {
		if (ctime - bucket->bw_last_published_time > CQOS_UNSUB_TIME) {
			cqos_op_type = (class_type == QOS_EXPORT)
					       ? CQOS_EXPORT_RBW
					       : CQOS_CLIENT_RBW;
			uMsg->cqos_ops |= 1 << (cqos_op_type - 1);
			bucket->bw_subscribed = false;
		}
	}

	if (iops_subscribed == true && iops_consumed != 0) {
		cqos_op_type = (class_type == QOS_EXPORT) ? CQOS_EXPORT_RIOPS
							  : CQOS_CLIENT_RIOPS;
		pMsg->cqos_ops |= 1 << (cqos_op_type - 1);
		if (class_type == QOS_EXPORT) {
			pMsg->export_riops = iops_consumed;
		} else if (class_type == QOS_CLIENT) {
			pMsg->client_riops = iops_consumed;
		}
		cqos_usage_add(&bucket->iops_usage, iops_consumed, ctime);
		bucket->iops_last_published_time = ctime;
		bucket->iops_consumed_intime = 0;
	} else if (iops_subscribed == true && iops_consumed == 0) {
		if (ctime - bucket->iops_last_published_time >
		    CQOS_UNSUB_TIME) {
			cqos_op_type = (class_type == QOS_EXPORT)
					       ? CQOS_EXPORT_RIOPS
					       : CQOS_CLIENT_RIOPS;
			uMsg->cqos_ops |= 1 << (cqos_op_type - 1);
			bucket->iops_subscribed = false;
		}
	}
}

/**
 * This function sends publish message to all subscribed nodes
 * of this export/client.
 *
 * Avl tree in each qos class contains all subscribed nodes. It is changed by
 * received messages, so it is only looked at with the class lock held.
 *
 * @param [in] qos class Pointer of the export/client.
 * @param [in] publish message that needs to be sent
 */
static void publish_bw_iops_values(qos_class_t *class_ptr,
				   const cluster_qos_msg *msg)
{
	struct gsh_reflist *hosts = cqos_hosts_get();
	struct glist_head *glist;

	if (hosts == NULL)
		return;

	glist_for_each(glist, &hosts->grl_list) {
		cqos_ceph_nodes_t *node =
			glist_entry(glist, cqos_ceph_nodes_t, cqos_node_list);
		cqos_nodes_info_t *info;
		cqos_nodes_info_t key;
		bool subscribed;

		memset(&key, 0, sizeof(key));
		key.node_addr = node->cqos_node_addr;

		PTHREAD_MUTEX_lock(&class_ptr->lock);
		info = cqos_avl_node_lookup(&class_ptr->cqos_subnodes,
					    &key.cqos_avl_node);
		subscribed = info != NULL &&
			     (info->subscribed_ops & msg->cqos_ops) != 0;
		PTHREAD_MUTEX_unlock(&class_ptr->lock);

		if (subscribed)
			cqos_process_send_msg(node, msg);
	}

	gsh_reflist_put(hosts);
}

/**
 * This function tells all nodes again what this export/client is subscribed
 * to, for the sake of a node that has just become connected.
 *
 * @param [in] qos class Pointer of the export/client.
 * @param [in] class_type is EXPORT/CLIENT
 */
static void cqos_resubscribe(qos_class_t *class_ptr,
			     qos_class_type_t class_type)
{
	int shift = class_type == QOS_EXPORT ? 0 : CQOS_CLIENT_RBW - 1;
	cluster_qos_msg msg;
	int i;

	memset(&msg, 0, sizeof(msg));
	msg.cqos_cmd = CQOS_SUBSCRIBE;

	if (class_type == QOS_EXPORT)
		msg.export_id = class_ptr->gsh_export->export_id;
	else
		msg.client_addr = class_ptr->gsh_client->cl_addrbuf;

	for (i = 0; i < QOS_OP_TYPES; i++) {
		qos_bucket_t *bucket;

		bucket = qos_get_bw_bucket(class_ptr, i);
		if (bucket != NULL && bucket->bw_subscribed)
			msg.cqos_ops |=
				1 << (shift + CQOS_EXPORT_RBW - 1 +
				      (class_ptr->combined_rw_bw_control ? 2
									 : i));

		bucket = qos_get_iops_bucket(class_ptr, i);
		if (bucket != NULL && bucket->iops_subscribed)
			msg.cqos_ops |=
				1
				<< (shift + CQOS_EXPORT_RIOPS - 1 +
				    (class_ptr->combined_rw_iops_control ? 2
									 : i));
	}

	if (msg.cqos_ops != 0)
		send_sub_unsub_msg_to_nodes(&msg);
}

/**
 * This function handles setting combined bw/iops bit in messages.
 *
 * In the message, cqos_ops field 12 bits are used for denoting op_type
 *
 * From Lower bits, 0,1,2 bits are used for export read/write/combined bw.
 *                  3,4,5 bits are used for export read/write/combined iops.
 *                  6,7,8 bits are used for client read/write/combined bw
 *                  9,10,11 bits are used for client read/write/combined iops.
 *
 * @param [in] qos class Pointer of the export/client.
 * @param [in] class_type is EXPORT/CLIENT
 * @param [in] publish cqos message that needs to be sent
 * @param [in] unsubscribe cqos message that needs to be sent
 */
static void cqos_handle_combined_bw_iops(qos_class_t *class_ptr,
					 qos_class_type_t class_type,
					 cluster_qos_msg *publish_qos_msg,
					 cluster_qos_msg *unsubscribe_qos_msg)
{
	cluster_qos_msg *pMsg = publish_qos_msg;
	cluster_qos_msg *uMsg = unsubscribe_qos_msg;

	if (class_ptr->combined_rw_bw_control == true) {
		if (class_type == QOS_EXPORT) {
			if (pMsg->cqos_ops & RW_EXP_BITS) {
				pMsg->cqos_ops &= ~RW_EXP_BITS;
				pMsg->cqos_ops |= 1 << (CQOS_EXPORT_CBW - 1);
			}
			if (uMsg->cqos_ops & RW_EXP_BITS) {
				uMsg->cqos_ops &= ~RW_EXP_BITS;
				uMsg->cqos_ops |= 1 << (CQOS_EXPORT_CBW - 1);
			}
		} else if (class_type == QOS_CLIENT) {
			if (pMsg->cqos_ops & RW_CLI_BITS) {
				pMsg->cqos_ops &= ~RW_CLI_BITS;
				pMsg->cqos_ops |= 1 << (CQOS_CLIENT_CBW - 1);
			}
			if (uMsg->cqos_ops & RW_CLI_BITS) {
				uMsg->cqos_ops &= ~RW_CLI_BITS;
				uMsg->cqos_ops |= 1 << (CQOS_CLIENT_CBW - 1);
			}
		}
	}

	if (class_ptr->combined_rw_iops_control == true) {
		if (class_type == QOS_EXPORT) {
			if (pMsg->cqos_ops & RW_IOP_EXP_BITS) {
				pMsg->cqos_ops &= ~RW_IOP_EXP_BITS;
				pMsg->cqos_ops |= 1 << (CQOS_EXPORT_CIOPS - 1);
			}
			if (uMsg->cqos_ops & RW_IOP_EXP_BITS) {
				uMsg->cqos_ops &= ~RW_IOP_EXP_BITS;
				uMsg->cqos_ops |= 1 << (CQOS_EXPORT_CIOPS - 1);
			}
		} else if (class_type == QOS_CLIENT) {
			if (pMsg->cqos_ops & RW_IOP_CLI_BITS) {
				pMsg->cqos_ops &= ~RW_IOP_CLI_BITS;
				pMsg->cqos_ops |= 1 << (CQOS_CLIENT_CIOPS - 1);
			}
			if (uMsg->cqos_ops & RW_IOP_CLI_BITS) {
				uMsg->cqos_ops &= ~RW_IOP_CLI_BITS;
				uMsg->cqos_ops |= 1 << (CQOS_CLIENT_CIOPS - 1);
			}
		}
	}
}

/**
 * This function creates publish/unsubscribe messages to be sent.
 *
 * It sends publish message if any I/Os are going on
 *
 * else it will send unsubscribe message for the ops
 *
 * In the message, cqos_ops field 12 bits are used for denoting op_type
 *
 * From Lower bits, 0,1,2 bits are used for export read/write/combined bw.
 *                  3,4,5 bits are used for export read/write/combined iops.
 *                  6,7,8 bits are used for client read/write/combined bw
 *                  9,10,11 bits are used for client read/write/combined iops.
 *
 * @param [in] qos class Pointer of the export/client.
 * @param [in] class_type is EXPORT/CLIENT
 */
static void cqos_send_publish_unsub_ps_pc(qos_class_t *class_ptr,
					  qos_class_type_t class_type)
{
	qos_bucket_t *bucket;
	qos_class_t *qos_class = class_ptr;
	cluster_qos_msg publish_qos_msg;
	cluster_qos_msg unsubscribe_qos_msg;

	if (qos_class == NULL)
		return;

	memset(&publish_qos_msg, 0, sizeof(cluster_qos_msg));
	memset(&unsubscribe_qos_msg, 0, sizeof(cluster_qos_msg));

	if (qos_class->bw_enabled)
		bucket = qos_get_bw_bucket(qos_class, QOS_WRITE);
	else
		bucket = qos_get_iops_bucket(qos_class, QOS_WRITE);

	if (bucket == NULL)
		return;

	PTHREAD_MUTEX_lock(&bucket->lock);
	populate_pubsub_write_info(bucket, class_ptr, class_type,
				   &publish_qos_msg, &unsubscribe_qos_msg);
	PTHREAD_MUTEX_unlock(&bucket->lock);

	if (qos_class->bw_enabled)
		bucket = qos_get_bw_bucket(qos_class, QOS_READ);
	else
		bucket = qos_get_iops_bucket(qos_class, QOS_READ);

	if (bucket == NULL)
		return;

	PTHREAD_MUTEX_lock(&bucket->lock);
	populate_pubsub_read_info(bucket, class_ptr, class_type,
				  &publish_qos_msg, &unsubscribe_qos_msg);
	PTHREAD_MUTEX_unlock(&bucket->lock);

	cqos_handle_combined_bw_iops(class_ptr, class_type, &publish_qos_msg,
				     &unsubscribe_qos_msg);

	/* If there is no bw/iops count filled, no need to send publish msg */
	if (publish_qos_msg.cqos_ops != 0) {
		publish_bw_iops_values(class_ptr, &publish_qos_msg);
	}

	/*
	 *  If unsubscribed ops are set, we need to send unsubscribe msg
	 *  It means there is no I/O happening for sometime for that op....
	 */
	if (unsubscribe_qos_msg.cqos_ops != 0) {
		send_sub_unsub_msg_to_nodes(&unsubscribe_qos_msg);
	}
}

/**
 * This function is a callback for each export to process and send cqos msgs.
 * this function will handle all export level cqos messages
 *
 * @param [in] gsh_export pointer
 * @param [in] state bool, true if subscriptions have to be sent again
 * @return true, there is no failure case for this function.
 */
static bool ps_cqos_pubsub_cb(struct gsh_export *gsh_export, void *state)
{
	if (gsh_export) {
		if (!gsh_export->qos_class)
			return true;
		if (*(bool *)state)
			cqos_resubscribe(gsh_export->qos_class, QOS_EXPORT);
		cqos_send_publish_unsub_ps_pc(gsh_export->qos_class,
					      QOS_EXPORT);
	}
	return true;
}

/**
 * This function is a callback for each client to process and send cqos msgs.
 * this function will handle all client level cqos messages
 *
 * @param [in] gsh_client pointer
 * @param [in] state bool, true if subscriptions have to be sent again
 * @return true, there is no failure case for this function.
 */
static bool pc_cqos_pubsub_cb(struct gsh_client *gsh_client, void *state)
{
	if (gsh_client) {
		if (!gsh_client->qos_class)
			return true;
		if (*(bool *)state)
			cqos_resubscribe(gsh_client->qos_class, QOS_CLIENT);
		cqos_send_publish_unsub_ps_pc(gsh_client->qos_class,
					      QOS_CLIENT);
	}
	return true;
}

/**
 * This function is a thread function for sending cqos messages
 *
 * This thread sends only publish/unsubscribe messages
 *
 * All subscribe messages sent only when I/O is initiated
 *
 * @param [in]  This thread not taking any params
 * @return      void *ptr, this thread doesn't return anything
 */
static void *cqos_pubsub_thread_func(void *arg)
{
	bool resubscribe;

	rcu_register_thread();

	/* The RPC layer has to be there before anything can be connected */
	nfs_init_wait();

	while (!admin_shutdown) {
		resubscribe = cqos_maintain_connections();

		switch (g_qos_config->qos_type) {
		case QOS_NOT_ENABLED:
			LogDebug(COMPONENT_QOS, "QOS not enabled :%d",
				 g_qos_config->qos_type);
			break;
		case QOS_PER_EXPORT_ENABLED:
			foreach_gsh_export(ps_cqos_pubsub_cb, false,
					   &resubscribe)
				;
			break;
		case QOS_PER_CLIENT_ENABLED:
			foreach_gsh_client(pc_cqos_pubsub_cb, &resubscribe)
				;
			break;
		case QOS_PEREXPORT_PERCLIENT_ENABLED:
			foreach_gsh_export(ps_cqos_pubsub_cb, false,
					   &resubscribe)
				;
			break;
		default:
			LogDebug(COMPONENT_QOS, " Something really wrong:%d",
				 g_qos_config->qos_type);
			break;
		}

		/*
		 * This thread wakes up based on cqos_msg_interval config value
		 * this config value is in milli seconds
		 */
		usleep(g_qos_config->cqos_msg_interval * CQOS_USEC_IN_MSEC);
	}

	rcu_unregister_thread();

	return NULL;
}

/**
 * This function creates thread required for sending cluster qos msgs
 *
 * @param [in] --
 */
pthread_t cqos_thread;

static void cqos_thread_init(void)
{
	int ret = 0;

	if (cqos_initialized == 0) {
		ret = pthread_create(&cqos_thread, NULL,
				     cqos_pubsub_thread_func, NULL);
		if (ret != 0) {
			LogFatal(COMPONENT_QOS,
				 "CQOS: Thread creation failed error %d (%s)",
				 errno, strerror(errno));
		}

		pthread_detach(cqos_thread);
	}
	cqos_initialized = 1;
	LogDebug(COMPONENT_QOS, "CQOS: Cluster QOS thread is initialized");
}

/**
 * This function is cluster QoS initialization function
 * This function gets called from nfs init time.
 *
 * It will get called only if QoS is enabled, and we have ceph nodes IPs.
 *
 * @param [in] --
 */
void cluster_qos_init(void)
{
	if (cqos_initialized == 0) {
		LogDebug(COMPONENT_QOS, "Cluster QOS thread_init");
		cqos_thread_init();
	}
}
